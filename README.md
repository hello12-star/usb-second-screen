# USB Second Screen

English | [简体中文](README.zh-CN.md)

Turn an Android tablet into a wired extended monitor for Windows over a single USB cable — no Wi-Fi, no local network required. 2800×2000@60fps verified with zero dropped frames, touch passthrough, same-frame cursor composition, and adaptive bitrate.

**New in v0.4: graphical control panel** — double-click `UssControlPanel.exe` for environment precheck, resolution switching, encoder selection and one-click streaming. No command line needed.

---

## 1. Requirements

| Item | Requirement | Notes |
|---|---|---|
| **Windows PC** | Windows 10 / 11 (x64) | Admin privileges required once to install virtual display driver |
| **PC GPU** | NVIDIA GPU (GTX 10 series+) **or** Intel iGPU (iGPU-only output mode) | Dual backend: NVENC + Intel oneVPL; **AMD not supported** |
| **Android Tablet** | Android 8.0+ (API 26+) with H.265 hardware decode | H.264 fallback is automatic when H.265 is unavailable |
| **USB Cable** | **Data-capable USB cable** (USB 3.0+ recommended) | Charge-only cables will not work; plug directly into PC port |
| **ADB** | `adb.exe` | From [Android SDK Platform Tools](https://developer.android.com/tools/releases/platform-tools) |

### Encoder selection

| GPU scenario | Recommended setting |
|---|---|
| NVIDIA discrete GPU (incl. hybrid laptops) | "Auto" or "NVIDIA" |
| iGPU-only laptops / dual-GPU switched to "iGPU output" | "Intel" (recent Intel driver required) |
| Dual-GPU machine forcing iGPU | Not available (frame on NVIDIA, no cross-GPU copy); the panel shows guidance |
| AMD GPUs | Not supported |

---

## 2. Quick Start (GUI, recommended)

> Download the latest `usb-second-screen-v*.zip` from **[Releases](https://github.com/hello12-star/usb-second-screen/releases)** and extract it to an ASCII path.

### Step 1: Install the virtual display driver (VDD)

> The control panel does not download or install drivers. See the bundled **`安装与配置指南.txt`** (Install & Setup Guide) for the full walkthrough.

1. Go to [VDD Releases](https://github.com/VirtualDrivers/Virtual-Display-Driver/releases) and download the latest `VirtualDisplayDriver-x64.Driver.Only.zip` (pick **x64**, not ARM64).
2. Extract it to a non-system drive (e.g. `D:\VirtualDisplayDriver`), find the `.inf` file → right-click → **Install**, confirm the UAC prompt.
3. In **Display settings**, set the virtual display to **Extend these displays**, and turn off HDR for it.
   - *Optional (90/120 Hz)*: add the resolution + refresh rate to `C:\VirtualDisplayDriver\vdd_settings.xml`, then disable & re-enable the driver in Device Manager.

### Step 2: Install ADB + enable USB debugging & install the app

1. **Install ADB**: download platform-tools from [Android SDK Platform Tools](https://developer.android.com/tools/releases/platform-tools) (direct link: `https://dl.google.com/android/repository/platform-tools-latest-windows.zip`), extract, and place the `platform-tools` folder next to `UssControlPanel.exe`.
2. On your tablet: **Settings → About → tap Build number 7 times** → **Developer options → enable USB debugging**.
3. Connect via USB cable and tap **Allow** (check *Always allow from this computer*).
4. Allow background running / disable battery optimization for **USB Second Screen**.
5. Install `USBSecondScreen.apk` from the zip on your tablet (or let Step 3 auto-install it on first launch).

Then double-click **`UssControlPanel.exe`** (if SmartScreen appears: first run `unblock-files.ps1` in the extracted folder; if it still appears click "More info" → "Run anyway") and confirm all three status lights are green.

### Step 3: One-click streaming

In the control panel:

1. Confirm all three status lights are green (VDD / tablet / encoder);
2. Pick the monitor & resolution (**"Fill screen"** = auto-switch to the tablet's physical resolution, no black bars), encoder, bitrate (40m+ recommended for high resolutions);
3. Click **"Start"** — a UAC prompt appears once per actual resolution switch.
4. Stop: click "Stop", or "Disconnect" in the tablet's settings panel.

### Step 4: Tablet-side settings

Tap the "Settings" button on the tablet screen: stream info, FPS badge toggle, emergency keyframe refresh, disconnect.

> Optional: to launch from the desktop, run `powershell -ExecutionPolicy Bypass -File .\install-shortcuts.ps1` in the extracted folder to create desktop shortcuts.

---

## 3. Command-line entry (debugging)

`tools/start.ps1` remains as the debug entry point (the GUI covers all of it):

```powershell
.\tools\start.ps1 -ApkPath .\USBSecondScreen.apk   # first run (auto-installs APK)
.\tools\start.ps1                                   # daily use
.\tools\stop.ps1                                    # stop & clean up
```

Common parameters: `-Fps 0` (follow virtual display), `-Bitrate 40m`, `-Width/-Height`, `-Serial`, `-MonitorName`. See the header of `tools/start.ps1` for the full list.

---

## 4. Architecture & measured performance

```
Windows side                                                 Android side
──────────                                                   ──────────
Virtual Display Driver (VDD)
  │
  ▼
DXGI Desktop Duplication capture (GPU cursor composition)
  │  ID3D11Texture2D (zero copy)
  ▼
Encoder backends: NVIDIA NVENC / Intel oneVPL (H.265 CBR, low latency)
  │                (auto H.264 fallback when H.265 unavailable)
  ▼
TCP (127.0.0.1:27183 video / 27184 control)
  └──── USB cable (adb reverse tunnel) ────▶ MediaCodec decode ──▶ SurfaceView (landscape)
```

### Measured latency (RTX 4060 Laptop → OPPO Pad 3, 2800×2000 @ 60 fps, H.265 40 Mbps CBR)

| Segment | Measured |
|---|---|
| PC (NVENC encode + TCP send) | 4–7 ms |
| Link (heartbeat RTT / 2) | 3–7 ms |
| Android decode (MediaCodec + Surface) | P50: 36–42 ms / P95: 54–63 ms |
| **Estimated end-to-end** | **P50: ~46–56 ms / P95: ~64–77 ms** |

Intel iGPU (oneVPL, iGPU-only output mode) reaches P50 ~61 ms end-to-end — same order as NVENC.

### Capability matrix

| Capability | Status | Notes |
|---|---|---|
| Wired extended display (Windows → Android) | ✅ | Landscape locked |
| Graphical control panel | ✅ | Precheck / resolution / encoder / one-click streaming |
| Hardware encode & decode | ✅ | NVENC + oneVPL dual backend, H.265 → H.264 auto fallback |
| Same-frame cursor composition | ✅ | No ghosting while dragging across screens |
| Fill mode | ✅ | PC-driven FILL (stretch, GUI default); FIT (letterbox) is a `--fill-mode fit` debug option |
| Adaptive bitrate & latency observability | ✅ | Via VIDEO_STATS and heartbeat RTT |
| Incompatible-device dialog | ✅ | Categorized errors + one-click diagnostics copy |
| Tablet-side live settings | ✅ | Stream info / FPS badge / IDR refresh / disconnect |
| Touch passthrough (tablet → PC) | ✅ | Single-touch mapped to mouse; stylus/multi-touch/keyboard ❌ |
| Audio forwarding | ❌ | — |
| Portrait / auto-rotate / AMD | ❌ | — |

---

## 5. Building from source

### Windows (`uss_app.exe`)

Requires CMake 3.20+ and a C++17 toolchain (MSVC or MinGW-w64 x64). NVENC and oneVPL headers are bundled under `third_party/`.

```powershell
cmake -B windows/build -S windows
cmake --build windows/build --config Release
# Output: windows/build/bin/uss_app.exe
```

### Control panel (`UssControlPanel.exe`)

Zero-dependency build (system .NET Framework 4.8 csc, no Visual Studio needed):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\ControlPanel\build.ps1
# Output: windows/ControlPanel/out/UssControlPanel.exe + UssModeSet.ps1
```

### Android

Requires Android SDK and **JDK 17 or 21**. Release signing is injected via `KEYSTORE_FILE/KEYSTORE_PASS` env vars (keystore not in repo):

```powershell
cd android
.\gradlew.bat assembleDebug   # debug APK
# release: set KEYSTORE_* env vars, then .\gradlew.bat assembleRelease
```

### Developer tools (`tools/`)

Debug/measurement scripts and probes (the release zip ships only `start.ps1`/`stop.ps1`):

| Script | Purpose |
|---|---|
| `start.ps1` / `stop.ps1` | Command-line start/stop (the GUI covers all of this) |
| `install-shortcuts.ps1` | Create desktop/start-menu shortcuts |
| `unblock-files.ps1` | Remove the download mark (for the SmartScreen prompt) |
| `fps_test_window.ps1` | Animated window on the virtual display (FPS measurement) |
| `ibeam_test.ps1` | Text cursor (I-beam) rendering test window |
| `dxgi_probe.cpp` | DXGI capture pipeline probe |
| `uss_bench.cpp` | Capture/encode benchmark harness |

---

## 6. FAQ

- **SmartScreen warning ("Windows protected your PC")**: the exe is not code-signed (personal project).
  - First try: in the extracted folder right-click `unblock-files.ps1` → **Run with PowerShell** (or `powershell -ExecutionPolicy Bypass -File .\unblock-files.ps1`) — it removes the "downloaded from the internet" mark, which removes the prompt triggered by the zip download mark;
  - If it still appears: click **"More info" → "Run anyway"**; verify you downloaded from this repo's official Releases page, and compare against the bundled **`SHA256SUMS.txt`** (PowerShell: `Get-FileHash .\usb-second-screen-vX.Y.Z.zip -Algorithm SHA256`).
- **"Virtual display not found"**: follow Step 1 above to install the VDD; or check Device Manager → Display adapters that the VDD is enabled.
- **UAC prompt on resolution switch**: expected. VDD 26.12.x on Windows 11 25H2 requires admin rights for mode changes; one prompt per actual switch.
- **Encoder status light red**: "NVENC unavailable" → update the NVIDIA driver; dual-GPU + iGPU → follow the guidance dialog; **AMD GPUs are not supported**.
- **Black screen / "This device is not yet compatible" dialog**: the tablet lacks a usable hardware video decoder (both H.265/H.264 unavailable). Use the "Copy diagnostics" button and email **3155662422@qq.com** with the device model.
- **Port in use (`127.0.0.1:27183`/`27184`)**: run `.\tools\stop.ps1` and retry.
- **Stuck on "Connecting" / timeout**: run `adb reverse --list` and confirm `tcp:27183` + `tcp:27184`; make sure the tablet isn't killing background apps.
- **adb hangs**: kill `adb.exe` in Task Manager, delete `%TEMP%\adb.log`, retry (the panel's re-check restarts the daemon).
- **Immediate error or black screen (HDR)**: the pipeline requires `B8G8R8A8_UNORM`; disable HDR on the virtual display.

---

## Feedback

Email **3155662422@qq.com** with the panel's log or the tablet-side diagnostics.

## Dependencies & licenses

| Component | License | Purpose |
|---|---|---|
| [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) | MIT | External virtual display driver (not bundled; manual install per the setup guide) |
| [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) | MIT | Bundled NVENC headers (`third_party/nvenc12`) |
| [oneVPL API headers](https://github.com/oneapi-src/oneVPL) | MIT | Bundled Intel oneVPL headers (`third_party/onevpl`) |
| Windows SDK | — | D3D11, DXGI, MF, Winsock2 |
