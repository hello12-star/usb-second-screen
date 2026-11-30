# USB Second Screen

English | [简体中文](README.zh-CN.md)

Turn an Android tablet into a wired extended monitor for Windows over a USB cable — no Wi-Fi, no local network required.

## Architecture

```
Windows                                                      Android
───────                                                      ───────
Virtual Display Driver (VDD)
  │
  ▼
DXGI Desktop Duplication (GPU cursor composition)
  │  ID3D11Texture2D (zero-copy)
  ▼
NVIDIA NVENC (H.265 / HEVC CBR, low-latency P1)
  │
  ▼
TCP (127.0.0.1:27183 video / 27184 control)
  └──── USB Cable (adb reverse tunnel) ────▶ MediaCodec HW Decode ──▶ SurfaceView (Landscape)
```

> **Why ADB reverse instead of USB AOA?**
> Windows automatically binds Android devices to MTP/WPD drivers (`WUDFWpdMtp`), which blocks `WinUsb_Initialize` with `ERROR_NOT_SUPPORTED (50)`. Using `adb reverse` tunnels local TCP over USB without replacing drivers or breaking MTP file transfer. Historical AOA/WinUSB source files (`aoa_host.*`, `usb_transport.*`, `AoaConnection.kt`) are kept for reference only and are **not active** (`USS_USE_ADB_TRANSPORT=1`).

## Features & Support Matrix

| Capability | Status | Notes |
|---|---|---|
| Wired extended display (Windows → Android) | ✅ Supported | Landscape locked (`screenOrientation="landscape"`) |
| Hardware encoding & decoding | ✅ Supported | NVIDIA NVENC H.265/HEVC → Android MediaCodec |
| Mouse cursor overlay | ✅ Supported | GPU cursor composition in DXGI capture; zero frame lag |
| Auto-reconnect on disconnect | ✅ Supported | Automatic `adb reverse` & handshake recovery |
| End-to-end latency telemetry | ✅ Supported | Heartbeat RTT + Android `VIDEO_STATS` reported every 5s |
| Touch input | ⚠️ Defensive only | Not a primary workflow; disabled/untested on tablet |
| Audio forwarding | ❌ Not supported | — |
| Keyboard / Stylus forwarding | ❌ Not supported | — |
| Portrait / Auto-rotation | ❌ Not supported | Locked to landscape |
| Intel QSV / AMD AMF | ❌ Not supported | NVIDIA GPU (NVENC) required |
| USB AOA (driverless) | ❌ Inactive | Blocked by Windows MTP driver binding |

## Measured Performance

Measured at **2800×2000 @ 60 fps**, H.265 40 Mbps CBR (`RTX 4060 Laptop` → `OPPO Pad 3`):

| Stage | Latency |
|---|---|
| PC (NVENC encode + TCP send) | 4–7 ms |
| USB Link (`RTT / 2` via heartbeat echo) | 3–7 ms |
| Android (MediaCodec decode + Surface render) | P50: 36–42 ms / P95: 54–63 ms |
| **Estimated End-to-End** | **P50: ~46–56 ms / P95: ~64–77 ms** |

Decoder input queue depth remains 0–1 with 0 dropped frames; the ~40 ms decode segment is inherent to MediaCodec hardware decoding + Surface vsync alignment.

## Prerequisites

- **Windows 10/11 (x64)** with an **NVIDIA GPU** supporting NVENC
- **[Virtual-Display-Driver (VDD)](https://github.com/VirtualDrivers/Virtual-Display-Driver)** (MIT, installed separately; binaries are not bundled in this repo)
- **Android 8.0+ (API 26+)** tablet with hardware H.265 decoding and **USB Debugging** enabled
- **ADB (`adb.exe`)** from [Android SDK Platform Tools](https://developer.android.com/tools/releases/platform-tools)

## Quick Start

1. **Install Virtual-Display-Driver (VDD)**
   Download and install VDD from the [official repository](https://github.com/VirtualDrivers/Virtual-Display-Driver). Make sure the virtual display is enabled in **Device Manager → Display adapters** and set Windows display mode to **Extend these displays**.
   *(Tip: Set the virtual display resolution to match your tablet's physical resolution, e.g., `2800x2000`, to avoid scaling/stretching.)*

2. **Enable USB Debugging & Install the Android App**
   - On your tablet: **Settings → About → tap Build number 7 times** → **Developer options → enable USB debugging**.
   - Connect via USB cable and tap **Allow** on the USB debugging prompt.
   - Install the APK (`adb install -r app-debug.apk`).
   - Disable battery optimization / allow background running for **USB Second Screen** so the OS does not kill the foreground service.

3. **Launch**
   ```powershell
   .\tools\start.ps1
   ```
   Optional flags:
   ```powershell
   .\tools\start.ps1 -Fps 60 -Bitrate 40m -Width 2800 -Height 2000
   .\tools\start.ps1 -NoCursor          # Disable cursor capture
   .\tools\start.ps1 -MonitorName DISPLAY18
   ```
   To stop:
   ```powershell
   .\tools\stop.ps1
   ```

## Building from Source

### Windows (`uss_app.exe`)

Requires CMake 3.20+ and a C++17 toolchain (MSVC or MinGW-w64 x64). NVENC headers (`third_party/nvenc12`) are bundled — no external Video Codec SDK download is required.

```powershell
cmake -B windows/build -S windows
cmake --build windows/build --config Release
# Output: windows/build/bin/uss_app.exe
```

### Android (`app-debug.apk`)

Requires Android SDK and **JDK 17 or JDK 21** (JDK 25 is incompatible with the embedded Gradle/Kotlin compiler).

```powershell
cd android
.\gradlew.bat assembleDebug --console-plain "-Dorg.gradle.java.home=C:\path\to\jdk-21"
# Output: android/app/build/outputs/apk/debug/app-debug.apk
```

## Dependencies & Licenses

| Component | License | Usage |
|---|---|---|
| [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) | MIT | External virtual display driver (not bundled) |
| [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) | MIT | Bundled NVENC header (`third_party/nvenc12`) |
| Windows SDK | — | D3D11, DXGI, D3DCompiler, Winsock2 (and WinUSB/SetupAPI for inactive AOA code) |

## FAQ & Troubleshooting

- **Port already in use / bind failed (`127.0.0.1:27183` / `27184`)**:
  Run `.\tools\stop.ps1` to clean up leftover `uss_app.exe` processes and `adb reverse` rules, then retry.
- **Connection timeout / stuck at "connecting"**:
  Check `adb reverse --list`. It should show both `tcp:27183` and `tcp:27184`. Ensure `uss_app.exe` is started before or by `start.ps1`.
- **`adb devices` shows `unauthorized` or times out**:
  - For `unauthorized`: Unlock the tablet and accept the "Allow USB debugging" dialog.
  - For `adb` hangs/timeouts on Windows: Kill `adb.exe`, delete the corrupted `%TEMP%\adb.log`, and run `adb start-server` (automated in `start.ps1`).
- **NVENC initialization fails with error `14` or `15` (`NV_ENC_ERR_INVALID_VERSION`)**:
  The NVENC header API version (`NVENCAPI_MAJOR_VERSION`) must not exceed what your NVIDIA GPU driver supports. The bundled `third_party/nvenc12` targets SDK 12.x (compatible with drivers such as 566.36+). Update your NVIDIA driver if you encounter version errors, or point `-DUSS_NVENC_SDK_DIR` to a matching SDK.
- **Black screen or immediate exit with HDR error**:
  Windows HDR desktops output `R16G16B16A16_FLOAT`, while the capture/NVENC pipeline requires `B8G8R8A8_UNORM`. Disable HDR on the virtual display in **Windows Settings → System → Display**.
