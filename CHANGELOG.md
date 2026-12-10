# Changelog

All notable changes to this project will be documented in this file.

## [v0.3.4] - 2026-12-10

### Fixes
- **Runtime Reconnect Recovery**: `AdbBridge::addReverse` now runs `adb start-server` (which blocks until the daemon is ready) and retries `adb reverse` once when the first attempt fails. The adb client does not wait for a cold-started daemon, so `adb reverse` returned exit code 1 on every retry after `adb.exe` was killed. Reconnect now succeeds on the first attempt in about 8 seconds, down from 19 attempts / 78–189 seconds that required manual intervention. The normal path is unaffected (no extra command when the first `adb reverse` succeeds), no files are deleted, and `setup` / `teardown` / reconnect timing are unchanged.

## [v0.3.3] - 2026-12-10

### Improvements
- **Reconnect Observability**: Disconnect/reconnect events (reconnect start, failure reason including exit code and adb stderr, success with attempt count) are now also written to stdout so they land in `dist/uss_app.log`. Previously they only went to `OutputDebugStringA`, which is invisible on a user machine, so a failed reconnect could not be diagnosed from the log. Failure lines are rate-limited (first attempt plus every 10th) to avoid flooding during the 1 s retry loop. No reconnect logic, timing, or state machine was changed.

### Notes
- A stability audit used the new logging to locate the root cause of the reconnect timeout seen when `adb.exe` is killed: `%TEMP%\adb.log` cannot be opened (Permission denied), so the adb daemon fails to start and every `adb reverse` returns exit code 1. The existing self-healing in `tools/start.ps1` only covers startup, not runtime reconnects.

## [v0.3.2] - 2026-12-09

### Fixes
- **Target vs. Effective Bitrate in the Tablet Settings Dialog**: The dialog now shows both the user-set target bitrate and the bitrate the PC encoder is currently using (the two differ while the adaptive loop is throttling). No protocol change: the effective value keeps coming from `CONFIG_VIDEO`, the target is tracked locally from the handshake and from the user's own requests.
- **Target Preserved Across Reconnects**: `HANDSHAKE_REQUEST.maxBitrate` now carries the PC's current target bitrate instead of the launch parameter, so reconnecting no longer resets the target shown on the tablet.
- **Bitrate Spinner Default**: The spinner now defaults to the target value rather than the effective value, so pressing "Apply" without touching the selection can no longer lower the target to a congestion-reduced value. Both values stay in the list and are labelled.

### Cleanup
- Removed the last unused `DxgiCapture` members (`m_cursorShapeBuf`, `m_drawPosX`, `m_drawPosY`, `m_hasDrawPos`).

## [v0.3.1] - 2026-12-01

### Fixes
- **Adaptive Bitrate Oscillation**: The Phase C loop could step up and be forced back down within 5 seconds on real hardware (each change rebuilds the encoder and forces an IDR, whose keyframe spike then looked like congestion). Added a post-change silence window (20 s down / 15 s up), two-consecutive-window congestion confirmation, a 60 s hold-down before recovery, and a one-shot warning when the effective bitrate stays below 70 % of the user target for 60 s.
- **Frame Rate Control Consolidated on PC**: The tablet settings dialog no longer offers an Hz selector (Hz is determined by the PC launch parameter and the virtual display's actual refresh rate). `FPS_ADAPT (0x33)` remains defined but is no longer sent by the app.
- **`tools/start.ps1` Default FPS**: `-Fps` now defaults to `0` = follow the virtual display's current refresh rate (falling back to 60 if it cannot be parsed), instead of a hard-coded 90 on 60 Hz panels.
- **Settings Dialog Bitrate List**: The current effective bitrate is now always present in the dropdown, so applying an unrelated change can no longer silently reset the target to a default preset.

### CI / Release
- `v0.3.0` tag pointed at a commit whose CI could not build (missing bundled NVENC include hint, non-executable `gradlew`), so the Release workflow produced no assets. `v0.3.1` is tagged on the fixed commit and republished.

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
