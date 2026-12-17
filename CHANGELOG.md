# Changelog

All notable changes to this project will be documented in this file.

## [v0.5.1] - 2026-12-17

### Added
- **`tools/unblock-files.ps1`**: removes the Mark of the Web (Zone.Identifier) from the shipped files, which clears the SmartScreen prompt triggered by extracting a downloaded zip. Shipped in the release zip; documented in README (both languages) and `安装与配置指南.txt` (section D).
- **`SHA256SUMS.txt`** release asset alongside the zip, for download integrity verification.

### Changed
- README FAQ / setup guide: SmartScreen guidance now suggests running `unblock-files.ps1` first, before falling back to "More info → Run anyway", and shows how to verify the SHA-256.
- Release zip now also includes `unblock-files.ps1`.

## [v0.5.0] - 2026-12-16

### Changed
- **VDD / ADB one-click install buttons removed from the control panel**: they proved unreliable in restricted environments (writable-path/permission issues). The panel now only detects environment state; installing VDD (driver .inf) and ADB (platform-tools) is manual, documented in the new bundled **`安装与配置指南.txt`** and pointer messages in the UI.
- **Control panel error messages made actionable**: every precheck/startup failure path (no VDD / VDD disabled / adb missing / unauthorized device / tunnel timeout / precheck exception / uSS app early exit) now tells the user what to do instead of "see log". Encoder precheck failures always show the guidance dialog (previously only dual-GPU + NVENC-class failures did); an early uss_app exit attaches the ERROR/WARN tail of its log.
- **Resolution-switch errors distinguished**: UAC cancelled vs. mode not registered (exit code 3) vs. switch failed; cancelling now says the current resolution can still be used.
- **Control panel remembers the last selected monitor** across sessions (`Settings.MonitorName`); the Start button shows a "正在启动…" state while starting.
- **Tablet reconnect status**: while AdbConnection auto-reconnects after an unexpected disconnect the tablet shows "连接已断开，正在自动重连…"; after retries are exhausted it shows "自动重连失败，请点「启动副屏」重新连接".

### Added
- **`docs/安装与配置指南.txt`** (human setup guide: VDD, ADB, tablet USB debugging/authorization, tablet app, FAQ) — also shipped in the release zip.
- **`docs/AGENT-SETUP.md`** (agent-oriented environment checklist: what to check, pass criteria, remediation per failure, known limitations).
- **Desktop shortcut script** `tools/install-shortcuts.ps1` now prefers the GUI (`UssControlPanel.exe`), falls back to `start.ps1`, and is included in the release zip.
- **`build.ps1` auto re-embeds `UssModeLib` as base64** into the shipped `UssModeSet.ps1` (single source `tools/UssModeLib.cs`; previously hand-pasted and could drift).

### Removed / Archived
- **AOA dead code out of default builds**: Windows `USS_BUILD_AOA` option (default OFF) excludes `aoa_host` / `usb_transport` and their WinUSB link libs; Android `AoaConnection.kt` moved to `android/legacy/` (not compiled; with a README on how to re-enable).

### Notes
- Efficiency measured, no code change needed: 2800×2000@60 sampling 54–58 fps, end-to-end P50 33–49 ms / P95 52–74 ms, 0 dropped frames, queue 0–1, zero ERROR/WARN; precheck ~1 s (encoder deep probe ~0.6 s), startup ~3.5 s.
- Large-file split (`session.cpp`, `ScreenService.kt`) evaluated and deferred (no functional need; concurrency-sensitive code). Section index comments added.

## [v0.4.0] - 2026-12-13

### Added
- **Graphical control panel** (`UssControlPanel.exe`, .NET Framework 4.8, zero dependencies): environment precheck lights (VDD / adb / encoder deep probe), one-click VDD driver install from official releases, VDD resolution switching with a "Fill screen" preset, encoder / bitrate selection, one-click streaming.
- **Intel iGPU encoding backend** (oneVPL, system-shipped `libvpl.dll`): iGPU-only laptops and dual-GPU machines in "iGPU output" mode are now supported; `--encoder auto|nvenc|qsv`.
- **H.264 runtime fallback**: tablets whose HEVC decoder fails at runtime send `CODEC_FALLBACK` (0x34) and the PC rebuilds its encoder as H.264 without dropping the session; handshake-level fallback (reporting H.265-unsupported) was already automatic.
- **Incompatible-device dialog**: categorized decoder errors; a final "not yet compatible" dialog shows device model / Android version / error and offers one-click diagnostics copy plus the feedback email.
- **Fill mode driven from the PC** (`CONFIG_VIDEO` 18B→19B, backward compatible): FILL (stretch) vs FIT (letterbox).
- **GPU environment guidance**: dual-GPU machines with broken NVENC get actionable advice (update driver / switch to iGPU output mode).
- **Tablet FPS badge** with a persistent settings toggle (stage zero).
- **Release signing**: APK signed with a fixed release keystore injected via `KEYSTORE_*` env vars; CI (`release.yml`) now packages the control panel and signed APK into the release zip.

### Fixed
- **Black screen at session start**: static frames are no longer skipped within 2 s of session start (VDD desktop rendering lag caused a black tablet screen until mouse movement).
- **VDD resolution switching on Windows 11 25H2 + VDD 26.12.3**: mode changes are gated by the host process and admin rights; the panel delegates to an elevated PowerShell child process (one UAC prompt per actual switch).
- **Silent decoder degradation**: internal HEVC→AVC candidate fallback did not notify the PC, which kept sending HEVC to an AVC decoder (guaranteed corruption). The service now detects `activeMime` mismatch and sends CODEC_FALLBACK.
- **Stability review fixes** (adversarially verified): data race on `videoCodec_` (now atomic); check-then-act race in the tablet fallback flag; fallback state reset on reconnect (previously a permanent-corruption loop); encoder-rebuild failure after codec fallback now retries the previous codec instead of dying; GUI single-instance guard; AOA demux table updated to dual-length entries; several start-chain failure paths made observable and recoverable.

### Notes
- AMD GPUs remain unsupported. Audio / touch / keyboard / stylus forwarding remain out of scope.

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
