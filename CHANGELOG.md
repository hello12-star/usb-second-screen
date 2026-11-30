# Changelog

All notable changes to this project will be documented in this file.

## [v0.3.0] - 2026-11-30

### Features & Improvements
- **Adaptive Bitrate Loop (Phase C)**: PC session dynamically scales NVENC bitrate down on peer frame drops or decoder queue buildup (`queueDepth >= 4`) and gradually recovers back toward the configured target bitrate after sustained healthy windows.
- **Tablet Settings UI (Phase C)**: Added in-app settings dialog (accessible from the status bar or top-right quick button) showing live stream resolution/fps/codec/decode latency, dynamic target fps (`30 / 60 / 90 / 120 Hz` via `FPS_ADAPT 0x33`) and bitrate (`10–80 Mbps` via `BITRATE_ADAPT 0x32`), manual IDR refresh, and disconnect controls.
- **Multi-Device Selection (Phase C)**: Exposed `--serial <id>` in `uss_app` and `-Serial` in `tools/start.ps1` / `tools/stop.ps1` for multi-device ADB setups.
- **90 Hz Default & Seamless Reconfigure**: Updated `tools/start.ps1` default `-Fps` to `90`; Android `handleVideoConfig` now avoids tearing down MediaCodec when only bitrate or fps changes.

## [v0.2.0] - 2026-11-30

### Features & Improvements
- **ADB Reverse Tunnel Transport**: Reliable USB wired extended display over `adb reverse` TCP (`127.0.0.1:27183` video / `27184` control), avoiding Windows MTP driver conflicts.
- **GPU Cursor Composition**: Mouse cursor is composited in DXGI capture with Per-Monitor V2 DPI awareness, real-time drag/edge fallback (`GetCursorInfo`), and high-contrast white/black-outlined rendering for inverted (I-beam) cursors.
- **End-to-End Latency Telemetry (A6)**: Heartbeat RTT echo (`direction=2`) + Android `VIDEO_STATS (0x31)` reporting P50/P95 decode latency, queue depth, and dropped frames every 5 seconds.
- **HDR Format Guard (A1)**: Detects non-`B8G8R8A8_UNORM` desktop formats (such as HDR `R16G16B16A16_FLOAT`) and exits with a clear message instead of streaming black frames.
- **Protocol & Transport Hardening (A2–A5)**: Protocol major version validation, unified 8 MB max video frame limit, graceful `DISCONNECT` flush on close, and defensive pointer/touch bounds clamping.
- **Bootstrap Script Enhancements (A7, B3)**: Configurable `-Width/-Height` (preserving current virtual display resolution by default), automatic `adb.exe` / `%TEMP%\adb.log` recovery on timeout, `-ApkPath` auto-install, and VDD download guidance.
- **Code Cleanup & Landscape Lock (A9–A10)**: Removed dead diagnostic/cursor/rotation code paths; Android app locked to landscape.

### Measured Latency (2800×2000 @ 60 fps, H.265 40 Mbps CBR)
- PC (encode + send): 4–7 ms
- USB Link (RTT/2): 3–7 ms
- Android (MediaCodec decode + Surface render): P50 36–42 ms / P95 54–63 ms
- **Estimated End-to-End**: **P50 ~46–56 ms / P95 ~64–77 ms** (queue depth 0–1, 0 dropped frames)

### Known Limitations
- NVIDIA GPU (NVENC) required; Intel QSV and AMD AMF are not yet supported.
- No audio, keyboard, or stylus forwarding.
- Locked to landscape orientation (portrait / auto-rotation not supported).
- Requires USB debugging enabled on the Android device.
