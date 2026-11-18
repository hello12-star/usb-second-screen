/**
 * USB Second Screen - 管线基准测试 (无网络依赖)
 *
 * 目的: 绕开 adb / Android App, 单独测量「采集 + 编码」的真实吞吐上限。
 *       用于验证采集层改动 (如"采集后立即 ReleaseFrame") 是否提升了帧率,
 *       不必等 App 连接, 也不受 adb 不稳定的影响。
 *
 * 与生产代码的关系: 直接复用 uss::capture::DxgiCapture 与
 *                   uss::encoder::NvencEncoder, 不复制任何业务逻辑,
 *                   因此测出的数字就是真实管线的能力。
 *
 * 用法:
 *   uss_bench --monitor \\.\DISPLAY17 --fps 60 --bitrate 15m [--seconds 20]
 *
 * 输出:
 *   每秒一行: 收到帧数 / 实际 fps / 编码耗时 / 跳过的静态帧 / 节流丢帧
 *   结束时汇总平均 fps。
 */

#include "capture/dxgi_capture.h"
#include "encoder/nvenc_encoder.h"

#include <Windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 解析 "--fps 60" 这类参数
bool NextValue(int argc, char** argv, int& i, std::string& out) {
    if (i + 1 >= argc) {
        return false;
    }
    out = argv[++i];
    return true;
}

// 码率: 支持 15000000 / 15000k / 15m
bool ParseBitrate(const std::string& s, uint32_t& out) {
    char* end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || v <= 0) {
        return false;
    }
    if (*end == 'k' || *end == 'K') {
        v *= 1000.0;
    } else if (*end == 'm' || *end == 'M') {
        v *= 1000000.0;
    } else if (*end != '\0') {
        return false;
    }
    out = static_cast<uint32_t>(v);
    return true;
}

std::wstring ToWide(const std::string& s) {
    if (s.empty()) {
        return std::wstring();
    }
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                        static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                          out.data(), n);
    return out;
}

void PrintUsage() {
    std::printf(
        "用法: uss_bench [选项]\n"
        "  --monitor <name>   采集目标显示器 (如 \\\\.\\DISPLAY17), 默认主屏\n"
        "  --fps <n>          目标帧率 (默认 60)\n"
        "  --bitrate <bps>    目标码率, 支持 15000000 / 15000k / 15m (默认 15m)\n"
        "  --seconds <n>      测量时长秒数 (默认 20)\n"
        "  --codec <h264|h265> 编码格式 (默认 h265)\n");
}

} // namespace

int main(int argc, char** argv) {
    std::string monitorName;
    uint32_t fps = 60;
    uint32_t bitrate = 15000000;
    int seconds = 20;
    bool useH265 = true;
    bool skipEncode = false;   // 只采集不编码: 用于分离"采集上限"与"编码开销"
    uint32_t preset = 2;       // NVENC 预设 1..4 (1 最快, 4 最清晰)
    bool enableCursor = false; // 是否把鼠标指针合成进画面 (调试用)

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        std::string value;
        if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        }
        if (arg == "--monitor") {
            if (!NextValue(argc, argv, i, value)) {
                std::printf("错误: --monitor 缺少取值\n");
                return 1;
            }
            monitorName = value;
        } else if (arg == "--fps") {
            if (!NextValue(argc, argv, i, value)) {
                std::printf("错误: --fps 缺少取值\n");
                return 1;
            }
            fps = static_cast<uint32_t>(std::atoi(value.c_str()));
            if (fps < 1 || fps > 480) {
                std::printf("错误: --fps 取值非法 (1..480)\n");
                return 1;
            }
        } else if (arg == "--bitrate") {
            if (!NextValue(argc, argv, i, value) || !ParseBitrate(value, bitrate)) {
                std::printf("错误: --bitrate 取值非法 (示例: 15000000 / 15000k / 15m)\n");
                return 1;
            }
        } else if (arg == "--seconds") {
            if (!NextValue(argc, argv, i, value)) {
                std::printf("错误: --seconds 缺少取值\n");
                return 1;
            }
            seconds = std::atoi(value.c_str());
            if (seconds < 1 || seconds > 600) {
                std::printf("错误: --seconds 取值非法 (1..600)\n");
                return 1;
            }
        } else if (arg == "--codec") {
            if (!NextValue(argc, argv, i, value)) {
                std::printf("错误: --codec 缺少取值\n");
                return 1;
            }
            useH265 = (value != "h264");
        } else if (arg == "--capture-only") {
            skipEncode = true;   // 只采集, 不编码: 测采集层真实上限
        } else if (arg == "--preset") {
            if (!NextValue(argc, argv, i, value)) {
                std::printf("错误: --preset 缺少取值\n");
                return 1;
            }
            preset = static_cast<uint32_t>(std::atoi(value.c_str()));
            if (preset < 1 || preset > 4) {
                std::printf("错误: --preset 取值非法 (1..4)\n");
                return 1;
            }
        } else if (arg == "--cursor") {
            enableCursor = true;   // 启用鼠标指针合成 (调试黑块/闪烁问题)
        } else {
            std::printf("错误: 未知参数 %s\n", arg.c_str());
            PrintUsage();
            return 1;
        }
    }

    // ---- 1. 初始化采集 ----
    uss::capture::DxgiCapture capture;
    uss::capture::CaptureConfig capConfig;
    capConfig.outputName = ToWide(monitorName);
    capConfig.targetFps = fps;
    capConfig.detectStatic = true;   // 与生产配置一致
    capConfig.enableCursorOverlay = enableCursor;

    const HRESULT hr = capture.Initialize(capConfig);
    if (FAILED(hr)) {
        std::printf("错误: 采集初始化失败 hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 1;
    }
    std::printf("采集已初始化: %ux%u @ %u fps\n",
                capture.GetWidth(), capture.GetHeight(), fps);

    // ---- 2. 初始化编码器 (复用采集的 D3D11 设备, 保证同一块 GPU) ----
    uss::encoder::NvencEncoder encoder;
    uss::encoder::NvencConfig encConfig;
    encConfig.width = capture.GetWidth();
    encConfig.height = capture.GetHeight();
    encConfig.fpsNum = fps;
    encConfig.fpsDen = 1;
    encConfig.bitrateBps = bitrate;
    encConfig.gopLength = 120;
    encConfig.presetLevel = preset;
    encConfig.codec = useH265 ? uss::encoder::NvencCodec::H265
                              : uss::encoder::NvencCodec::H264;

    // 复用采集的 D3D11 设备, 保证采集与编码在同一块 GPU 上 (零拷贝前提)
    if (!encoder.Initialize(encConfig, capture.GetDevice())) {
        std::printf("错误: 编码器初始化失败 status=%d\n",
                    static_cast<int>(encoder.GetLastStatus()));
        return 1;
    }
    std::printf("编码器已初始化: %s %ux%u, %u bps\n",
                useH265 ? "H.265" : "H.264",
                capture.GetWidth(), capture.GetHeight(), bitrate);

    // ---- 3. 跑主循环: 纯采集 + 编码, 不做任何网络发送 ----
    std::printf("\n开始测量 %d 秒 (无网络, 纯管线)...\n", seconds);
    std::printf("%6s %8s %8s %10s %10s %10s\n",
                "秒", "收到", "编码帧", "fps", "编码ms", "节流丢");

    const int64_t startUs = NowUs();
    const int64_t endUs = startUs + static_cast<int64_t>(seconds) * 1000000;

    uint64_t totalAcquired = 0;      // 采集到的帧 (含静态)
    uint64_t totalEncoded = 0;       // 实际编码的帧
    uint64_t totalStatic = 0;        // 跳过的静态帧
    uint64_t totalEncodeUs = 0;      // 编码总耗时
    uint64_t totalBytes = 0;         // 编码后总字节
    uint64_t totalAcquireUs = 0;     // AcquireFrame 总耗时 (含等待)
    uint64_t totalAcquireCalls = 0;  // AcquireFrame 调用次数

    int64_t windowStartUs = startUs;
    uint64_t windowAcquired = 0;
    uint64_t windowEncoded = 0;
    uint64_t windowEncodeUs = 0;
    int lastThrottle = 0;

    while (true) {
        const int64_t now = NowUs();
        if (now >= endUs) {
            break;
        }

        uss::capture::CapturedFrame frame;
        const int64_t tAcq0 = NowUs();
        const auto status = capture.AcquireFrame(50, frame);
        const int64_t tAcq1 = NowUs();
        totalAcquireUs += static_cast<uint64_t>(tAcq1 - tAcq0);
        ++totalAcquireCalls;

        if (status == uss::capture::CaptureStatus::NoFrame) {
            continue;
        }
        if (status == uss::capture::CaptureStatus::FrameUnchanged) {
            ++totalStatic;
            capture.ReleaseFrame();
            continue;
        }
        if (status != uss::capture::CaptureStatus::Ok) {
            capture.ReleaseFrame();
            continue;
        }

        ++totalAcquired;
        ++windowAcquired;

        if (skipEncode) {
            // 只采集: 直接释放, 不编码 (测量采集层上限)
            ++totalEncoded;
            ++windowEncoded;
            capture.ReleaseFrame();
            continue;
        }

        const int64_t t0 = NowUs();
        uss::encoder::EncodedPacket packet;
        const bool ok = encoder.Encode(frame.texture,
                                       static_cast<uint64_t>(frame.ptsUs),
                                       false, packet);
        const int64_t t1 = NowUs();

        capture.ReleaseFrame();

        if (ok) {
            ++totalEncoded;
            ++windowEncoded;
            totalEncodeUs += static_cast<uint64_t>(t1 - t0);
            windowEncodeUs += static_cast<uint64_t>(t1 - t0);
            totalBytes += packet.data.size();
        }

        // 每秒打印一行
        const int64_t elapsed = now - windowStartUs;
        if (elapsed >= 1000000) {
            const double secs = static_cast<double>(elapsed) / 1e6;
            const int throttle = static_cast<int>(capture.GetThrottleDropCount());
            const int throttleDelta = throttle - lastThrottle;
            lastThrottle = throttle;

            std::printf("%6.1f %8llu %8llu %8.1f %10.2f %10d\n",
                        static_cast<double>(now - startUs) / 1e6,
                        static_cast<unsigned long long>(windowAcquired),
                        static_cast<unsigned long long>(windowEncoded),
                        static_cast<double>(windowEncoded) / secs,
                        windowEncoded > 0
                            ? static_cast<double>(windowEncodeUs) /
                                  static_cast<double>(windowEncoded) / 1000.0
                            : 0.0,
                        throttleDelta);

            windowStartUs = now;
            windowAcquired = 0;
            windowEncoded = 0;
            windowEncodeUs = 0;
        }
    }

    // ---- 4. 汇总 ----
    const double totalSecs = static_cast<double>(NowUs() - startUs) / 1e6;
    std::printf("\n===== 汇总 (%.1f 秒) =====\n", totalSecs);
    std::printf("采集帧数      : %llu\n",
                static_cast<unsigned long long>(totalAcquired));
    std::printf("编码帧数      : %llu\n",
                static_cast<unsigned long long>(totalEncoded));
    std::printf("跳过静态帧    : %llu\n",
                static_cast<unsigned long long>(totalStatic));
    std::printf("节流丢帧      : %llu\n",
                static_cast<unsigned long long>(capture.GetThrottleDropCount()));
    std::printf("平均 fps      : %.1f  (目标 %u)\n",
                static_cast<double>(totalEncoded) / totalSecs, fps);
    std::printf("平均编码耗时  : %.2f ms/帧\n",
                totalEncoded > 0
                    ? static_cast<double>(totalEncodeUs) /
                          static_cast<double>(totalEncoded) / 1000.0
                    : 0.0);
    std::printf("平均码率      : %.2f Mbps\n",
                totalSecs > 0
                    ? static_cast<double>(totalBytes) * 8.0 / totalSecs / 1e6
                    : 0.0);
    std::printf("编码占空比    : %.1f%%\n",
                totalSecs > 0
                    ? static_cast<double>(totalEncodeUs) / (totalSecs * 1e6) * 100.0
                    : 0.0);

    // 关键诊断: AcquireFrame 平均耗时。若远大于 1/fps, 说明在等 DXGI 给帧,
    // 瓶颈在采集源 (屏幕刷新率/内容生成速度), 不在编码或传输。
    std::printf("AcquireFrame  : %.2f ms/次 (%llu 次, 共 %.1f 秒)\n",
                totalAcquireCalls > 0
                    ? static_cast<double>(totalAcquireUs) /
                          static_cast<double>(totalAcquireCalls) / 1000.0
                    : 0.0,
                static_cast<unsigned long long>(totalAcquireCalls),
                static_cast<double>(totalAcquireUs) / 1e6);
    std::printf("时间账目      : 采集 %.1fs + 编码 %.1fs = %.1fs / 总 %.1fs\n",
                static_cast<double>(totalAcquireUs) / 1e6,
                static_cast<double>(totalEncodeUs) / 1e6,
                static_cast<double>(totalAcquireUs + totalEncodeUs) / 1e6,
                totalSecs);

    encoder.Destroy();
    capture.Shutdown();
    return 0;
}
