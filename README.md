# USB Second Screen

English | [简体中文](README.zh-CN.md)

Turn an Android tablet into a wired extended monitor for Windows over a single USB cable — no Wi-Fi, no local network required. Supports high refresh rate (90 fps tested), synchronized cursor composition, adaptive bitrate, and in-app settings.

---

## 1. Requirements

| Item | Requirement | Notes |
|---|---|---|
| **Windows PC** | Windows 10 / 11 (x64) | Admin privileges required once to install virtual display driver |
| **PC GPU** | **NVIDIA GPU** (GTX 10 series or newer) | Uses NVIDIA NVENC hardware encoding |
| **Android Tablet** | Android 8.0+ (API 26+) with H.265 hardware decode | Supported on most modern tablets |
| **USB Cable** | **Data-capable USB cable** (USB 3.0+ recommended) | Charge-only cables will not work; plug directly into PC port |
| **ADB** | `adb.exe` | From [Android SDK Platform Tools](https://developer.android.com/tools/releases/platform-tools) |

---

## 2. Quick Start for End Users (No Build Required)

> Download the latest `usb-second-screen-v*.zip` from **[Releases](https://github.com/hello12-star/usb-second-screen/releases)** and extract it to an ASCII path (e.g., `D:\usb-second-screen`).

### Step 1: Install & Configure Virtual-Display-Driver (VDD)

1. Download and install **[Virtual-Display-Driver (VDD)](https://github.com/VirtualDrivers/Virtual-Display-Driver)**.
2. Open **Device Manager** (`Win + X`) → **Display adapters** and verify **Virtual Display Driver** is enabled.
3. Right-click Desktop → **Display settings** → select the second display → set Multiple displays to **Extend these displays**.
4. Set the virtual display resolution to match your tablet's physical resolution (e.g., `2800×2000` or `2560×1600`) to avoid stretching.
   - *Optional (90 Hz / 120 Hz)*: Add `<resolution><width>2800</width><height>2000</height><refresh_rate>90</refresh_rate></resolution>` to `C:\VirtualDisplayDriver\vdd_settings.xml`, disable & re-enable VDD in Device Manager, then pick 90 Hz in **Advanced display settings**.

### Step 2: Enable USB Debugging & Install the App

1. On your tablet: **Settings → About → tap Build number 7 times** → **Developer options → enable USB debugging**.
2. Connect via USB cable and tap **Allow** (check *Always allow from this computer*).
3. Allow background running / disable battery optimization for **USB Second Screen** so the OS does not kill the service.
4. Install `USBSecondScreen-debug.apk` on your tablet (or pass `-ApkPath` in Step 3 to install automatically).

### Step 3: Launch

Run PowerShell in the extracted folder:

```powershell
# First run (auto-installs APK; fps follows the virtual display's refresh rate, 40 Mbps)
.\tools\start.ps1 -ApkPath .\USBSecondScreen-debug.apk

# Subsequent runs (fps follows the display, 40 Mbps, preserves current virtual display resolution)
.\tools\start.ps1
```

#### Common Options

| Flag | Default | Description |
|---|---|---|
| `-Fps` | `0` (follow display) | Target frame rate; `0` = use the virtual display's current refresh rate (e.g. `60`, `90`, `120`) |
| `-Bitrate` | `40m` | Initial target bitrate (e.g. `20m`, `40m`, `60m`) |
| `-Width` / `-Height` | `0` (unchanged) | Explicitly switch virtual display resolution |
| `-NoCursor` | off | Disable GPU cursor composition |
| `-MonitorName` | auto-detect | Explicitly specify display (e.g. `DISPLAY18`) |
| `-Serial` | first device | Target Android device serial for multi-device setups |
| `-ApkPath` | empty | Auto-install APK if missing on tablet |

### Step 4: Daily Usage & Stopping

- **Move windows to the tablet**: Drag windows across the screen edge or press **`Win + Shift + Left/Right Arrow`**.
- **In-app Settings**: Tap the subtle **Settings** button in the top-right corner (or on the bottom bar when idle) to inspect live resolution/fps/decode latency, switch the **target bitrate (10–80 Mbps)**, request an IDR keyframe refresh, or disconnect. The dialog shows the target bitrate next to the bitrate currently in effect, which can be lower while the adaptive loop is throttling. Frame rate is configured on the PC side (`-Fps`) so it always matches the virtual display's real refresh rate.
- **Stop**:
  ```powershell
  .\tools\stop.ps1
  ```

---

## 3. Architecture & Measured Performance

```
Windows                                                      Android
───────                                                      ───────
Virtual Display Driver (VDD)
  │
  ▼
DXGI Desktop Duplication (Per-Monitor V2 DPI + GPU cursor composition)
  │  ID3D11Texture2D (zero-copy)
  ▼
NVIDIA NVENC (H.265 / HEVC CBR, low-latency P1)
  │
  ▼
TCP (127.0.0.1:27183 video / 27184 control)
  └──── USB Cable (adb reverse tunnel) ────▶ MediaCodec HW Decode ──▶ SurfaceView (Landscape)
```

> **Why ADB reverse instead of USB AOA?**
> Windows automatically binds Android devices to MTP/WPD drivers (`WUDFWpdMtp`), blocking `WinUsb_Initialize` with `ERROR_NOT_SUPPORTED (50)`. `adb reverse` tunnels local TCP over USB without replacing drivers or breaking MTP file transfer. Historical AOA files are kept for reference only and are **inactive**.

### Measured Latency (2800×2000 @ 60 fps, H.265 40 Mbps CBR, RTX 4060 Laptop → OPPO Pad 3)

| Stage | Latency |
|---|---|
| PC (NVENC encode + TCP send) | 4–7 ms |
| USB Link (`RTT / 2` via heartbeat echo) | 3–7 ms |
| Android (MediaCodec decode + Surface render) | P50: 36–42 ms / P95: 54–63 ms |
| **Estimated End-to-End** | **P50: ~46–56 ms / P95: ~64–77 ms** |

### Capability Matrix

| Capability | Status | Notes |
|---|---|---|
| Wired extended display | ✅ Supported | Landscape locked |
| Hardware encode & decode | ✅ Supported | NVIDIA NVENC H.265 → MediaCodec |
| Synchronized mouse cursor | ✅ Supported | Per-Monitor V2 DPI, drag/edge-safe, high-contrast I-beam |
| Adaptive bitrate & latency telemetry | ✅ Supported | Closed-loop via `VIDEO_STATS` & RTT echo |
| In-app settings UI | ✅ Supported | Live stream info, target vs. effective bitrate (10–80 Mbps), IDR refresh, disconnect (Hz is configured on the PC side) |
| Auto-reconnect & multi-device | ✅ Supported | Automatic `adb reverse` recovery; `-Serial` flag |
| Audio / Keyboard / Stylus | ❌ Not supported | — |
| Portrait / QSV / AMF | ❌ Not supported | — |

---

## 4. Building from Source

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

---

## 5. FAQ & Troubleshooting

- **Port already in use / bind failed (`127.0.0.1:27183` / `27184`)**: Run `.\tools\stop.ps1` and retry.
- **Stuck at "connecting"**: Verify `adb reverse --list` contains `tcp:27183` and `tcp:27184`.
- **`adb devices` shows `unauthorized` or hangs**: Accept the USB debugging dialog on the tablet. On Windows `adb` hangs, `start.ps1` automatically kills `adb.exe`, deletes `%TEMP%\adb.log`, and restarts the server.
- **NVENC error `14` or `15` (`NV_ENC_ERR_INVALID_VERSION`)**: Update your NVIDIA driver (bundled `third_party/nvenc12` targets SDK 12.x, tested on driver 566.36+), or pass `-DUSS_NVENC_SDK_DIR`.
- **Black screen / immediate exit with HDR error**: Disable HDR on the virtual display in **Windows Settings → System → Display**.

---

## Dependencies & Licenses

| Component | License | Usage |
|---|---|---|
| [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) | MIT | External virtual display driver (not bundled) |
| [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) | MIT | Bundled NVENC header (`third_party/nvenc12`) |
| Windows SDK | — | D3D11, DXGI, D3DCompiler, Winsock2 (inactive AOA code also links WinUSB/SetupAPI) |
