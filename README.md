# USB Second Screen

**平板通过 USB 数据线做 Windows 扩展屏** —— 自用项目，仿 ExtensoDesk 架构。

## 架构

```
Windows: IddCx 虚拟显示器 → DXGI 采集 → NVENC H.265 编码 → WinUSB AOA Bulk 传输
                                                                        ↓ USB 数据线
Android: AOA Accessory 接收 → MediaCodec 硬解 → SurfaceView 显示 → 触摸回传
```

## 特性

- ✅ 纯 USB 数据线连接，**不走网络**（无需 WiFi/USB tethering）
- ✅ 真扩展屏（非镜像），支持横竖屏
- ✅ GPU 硬件编码（NVENC）+ 硬件解码（MediaCodec）
- ✅ 多点触控 + 手写笔压感
- ✅ 目标延迟 < 30ms（120Hz 平板）

## 项目结构

```
usb-second-screen/
├── protocol/              # 共享协议定义 (C header)
├── windows/
│   ├── transport/         # WinUSB + AOA Host 通信层
│   ├── capture/           # DXGI Desktop Duplication 屏幕采集
│   ├── encoder/           # NVENC H.265 硬件编码
│   ├── input/             # Windows 输入注入 (InjectTouchInput)
│   ├── driver/            # IddCx 虚拟显示器驱动 (复用 Virtual-Display-Driver)
│   └── app/               # PC 控制界面
├── android/
│   └── app/
│       └── src/main/java/com/usbsecondscreen/
│           ├── usb/       # AOA 配件通信
│           ├── decoder/   # MediaCodec 视频解码
│           ├── display/   # SurfaceView 显示
│           ├── input/     # 触摸/手写笔采集
│           └── service/   # 前台服务
├── tools/                 # 构建脚本
└── docs/                  # 设计文档
```

## 依赖的开源组件

| 组件 | 许可证 | 用途 |
|---|---|---|
| [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) | MIT | IddCx 虚拟显示器驱动 |
| [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) | MIT | NVENC 封装 |
| [libusb](https://github.com/libusb/libusb) | LGPL-2.1 | USB 通信基础库 |

## 开发进度

- [x] Phase 0: 设计文档 + 协议定义
- [ ] Phase 1: 最小可用（虚拟屏 + 采集 + 编码 + USB + 解码 + 显示）
- [ ] Phase 2: 触摸注入 + 横竖屏 + 码率自适应
- [ ] Phase 3: 手写笔压感 + 音频 + 4K/120Hz

## 系统要求

- **Windows**: Windows 10 2004+ (IddCx 1.5)
- **Android**: Android 8.0+ (API 26+), H.265 硬解
- **GPU**: NVIDIA GTX 10 系列+（NVENC）/ Intel QSV / AMD AMF
- **USB**: 数据线（USB 2.0 可用，USB 3.0+ 推荐）

## 开发环境

- Windows: Visual Studio 2022 + WDK (Windows Driver Kit)
- Android: Android Studio Hedgehog+ / Kotlin 1.9+
