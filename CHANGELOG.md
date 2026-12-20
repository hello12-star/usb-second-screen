# Changelog

All notable changes to this project will be documented in this file.

## [v0.5.2] - 2026-12-20

### Fixed
- **60 fps frame-rate floor**: the PC-side rate limiter (a wall-clock "time slot" bucketing check that dropped any frame landing in an already-used 16.6 ms bucket) was replaced with an absolute-deadline pacer (`nextEmitUs_`). The bucket check dropped a whole slot whenever a frame arrived a few microseconds early, and the pattern drifted every 3–4 frames, capping real output at 40–50 fps even though encoding could sustain 100+ fps. Frames are now never dropped; they wait for the next deadline and the schedule advances by a fixed `1e6/targetFps`.
- **Static-frame false positives on video (MPO/overlay)**: `LastPresentTime` can stay frozen while a hardware-overlay video (e.g. a Bilibili player) is actually animating; the old `isStatic` check then skipped encoding and dropped the rate to 40–50 fps (turning on danmaku made DWM composite into the desktop image, unfreezing it, which is why danmaku appeared to "restore" 60 fps). Static detection now confirms with an 8×8 grid content signature on the copy texture before skipping; a changed signature forces the frame to be encoded. Only candidate-static frames pay the readback cost.
- Stats line now reports a "节拍等待" (pacer wait) term so the wait vs. encode split is visible in the log.
- **Tablet refresh rate now follows the stream target** (`ScreenService.applyPreferredRefreshRate`): the app pins the window's `preferredDisplayModeId` / `preferredRefreshRate` to the display mode closest to `videoFps` (set on display attach and on every `CONFIG_VIDEO` / `FPS_ADAPT`). The tablet panel is variable-refresh (48/50/60/90/120/144 Hz) and otherwise sat at its own dynamic rate, which is why a tablet-side fps test read ~83 fps regardless of setting 60 or 90. Best-effort: some ROMs (e.g. OPPO) still report their own active mode, though SurfaceFlinger presents the surface at the requested rate.

### Notes
- **The fps figure on a test page running on the virtual display is the *source* present rate, not the stream rate.** The VDD is a software presenter: it emits one frame per DWM present and does not throttle to its declared Hz (a 60 Hz-declared mode can present 100+ fps). The PC pacer caps the *stream* (`--fps 60` -> 60.0 fps), but cannot lower the source's own rate.
- **90 fps ceiling is the PC single-threaded capture+encode loop, not the tablet**: effective rate ≈ 1/(source frame interval + encode time). With encode 10ms + source 10ms the ceiling is ~50–65 fps; with encode 4–5ms, 90 fps is reachable (measured 87–90 fps after the pacer fix, tablet SurfaceView 83–87). At 2800×2000 H.265 the tablet *also* saturates at 90 fps: peer queue 6–8/8 overflow, ~20 dropped frames per 5 s, decode P50 ≈ 98 ms (mostly queue wait). A true 90 fps needs the capture and encode split into pipeline threads (not yet done) and a tablet that can drain 90 fps at this resolution.
- **"Drops ~20 fps when closing a window / switching"** is content-driven: when the desktop goes static the source stops presenting, so the stream legitimately falls to 0 (static frames are skipped).

### Verification
- Live 2560×1600 @ 60 fps H.265/NVENC on the virtual display: PC 状态 60.0 fps, `上层限速丢帧 0`, encode ~10.5 ms + pacer wait ~3.9 ms; tablet SurfaceView BufferQueue `fps=59.7–60.6`, peer queue 0, peer dropped frames 0. Static desktop correctly drops to 0 fps (nothing presenting).
- After the pacer reset-threshold fix (`now > nextEmit + 2*interval` instead of `+1*interval`): `--fps 90` went from 48–62 fps (repeated per-frame resets) to 87–90 fps stable when encode ≤ 5 ms.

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
